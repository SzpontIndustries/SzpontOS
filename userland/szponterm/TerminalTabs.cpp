#include "TerminalTabs.hpp"
#include <SzpontTerminal/TerminalControls.hpp>
#include <X11/keysym.h>
#include <X11/Xlib.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <pthread.h>
#include <unistd.h>

namespace SzponTerm {
using namespace SzpontUI;
using SzpontUI::Window;
using namespace SzpontTerminal;

static std::string tab_title(const TerminalWidget &tab) {
    if (!tab.finished()) return tab.title();
    return "[" + tab.exit_label() + "] " + tab.title();
}

class SessionMenu final : public ListBox {
public:
    SessionMenu() {
        set_visible(false);
        set_wants_tab(true);
    }

private:
    void on_mouse_down(MouseEvent &event) override {
        // ListBox already activates a click on the current selection.
        int before = selected();
        ListBox::on_mouse_down(event);
        if (selected() != before) activate_selection();
    }
    void on_mouse_wheel(MouseEvent &event) override {
        // Even a one-row menu must not skip every other session.
        restore_view(first_visible() + (event.wheel() < 0 ? -1 : 1));
        event.accept();
    }
    void on_focus_out(Event &) override { set_visible(false); }
};

TerminalTabs::TerminalTabs(Window &window) : Widget("TerminalTabs"), window_(window) {
    sessions_ = std::make_shared<SessionMenu>();
    sessions_->on_activated.connect([this](int index) {
        // Every mutation of tabs_ dismisses the menu via switch_tab.
        if (sessions_->is_visible() && !dialog_->is_visible() && !closing_window_ &&
            index >= 0 && index < static_cast<int>(tabs_.size())) switch_tab(index);
    });
    dialog_->on_dismissed.connect([this] {
        if (tabs_.empty()) {
            Application::instance()->quit(1);
            return;
        }
        reviewed_tab_.reset();
        sync_attention();
        // DialogPanel dismisses before invoking its confirmation callback.
        // Let the close commit first so a dying PTY never gets a focus-in.
        Application::instance()->set_timeout(0, [weak = weak_from_this(), previous = previous_focus_] {
            auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
            if (!self || self->closing_window_ || self->tabs_.empty() || self->dialog_->is_visible() ||
                self->window_.focused_widget()) return;
            auto tab = self->tabs_[self->active_tab_];
            if (tab->closing()) return;
            auto focus = std::dynamic_pointer_cast<Widget>(previous.lock());
            if (focus && (focus == tab || focus->parent() == tab.get())) focus->set_focus();
            else tab->restore_input_focus();
        });
    });
    profile_connection_ = TerminalProfiles::instance().changed.connect([this] {
        arrange(bounds());
        update();
    });
}

TerminalTabs::~TerminalTabs() {
    TerminalProfiles::instance().changed.disconnect(profile_connection_);
}

bool TerminalTabs::tab_bar_visible(bool adding) const {
    const auto &mode = TerminalProfiles::instance().current().tab_mode;
    return mode == "always" || (mode == "multiple" && tabs_.size() + adding > 1);
}

void TerminalTabs::arrange(Rect bounds) {
    Widget::arrange(bounds);
    int top = tab_bar_visible() ? ui_px(36) : 0;
    tab_bar_rect_ = {0, 0, width(), top};
    layout_tabs(true);
    for (auto &tab : tabs_) tab->arrange({0, top, width(), std::max(0, height() - top)});
    dialog_->arrange({0, 0, width(), height()});
    if (sessions_->is_visible()) sessions_->set_selected(sessions_->selected());
    update_hints();
}

void TerminalTabs::update_hints() {
    if (tabs_.empty()) return;
    auto &tab = *tabs_[active_tab_];
    auto chrome = tab.chrome_size();
    chrome.height += tab_bar_rect_.height;
    int w = tab.cell_width(), h = tab.cell_height();
    X11Backend::instance().set_window_size_hints(window_.backend_handle(), chrome, {w, h},
        {chrome.width + 24 * w, chrome.height + 6 * h});
}

void TerminalTabs::sync_window_title() {
    if (tabs_.empty()) return;
    auto title = tab_title(*tabs_[active_tab_]);
    window_.set_title(title.empty() ? "SzponTerm" : title + " — SzponTerm");
    update(tab_bar_rect_);
}

bool TerminalTabs::viewing(const TerminalWidget *tab) const {
    return window_.is_focused() && window_.is_visible() && !dialog_->is_visible() &&
           !tabs_.empty() && tabs_[active_tab_].get() == tab && tab->is_visible();
}

void TerminalTabs::set_window_attention(bool requested) {
    if (attention_requested_ == requested) return;
    auto &backend = X11Backend::instance();
    auto *display = backend.display();
    auto *data = static_cast<X11WindowData *>(window_.backend_handle());
    if (!display || !backend.root_window() || !data || !data->x_win) return;
    if (!state_atom_) state_atom_ = XInternAtom(display, "_NET_WM_STATE", False);
    if (!attention_atom_) attention_atom_ = XInternAtom(display, "_NET_WM_STATE_DEMANDS_ATTENTION", False);
    if (!state_atom_ || !attention_atom_) return;

    XEvent event{};
    auto &message = event.xclient;
    message.type = ClientMessage;
    message.display = display;
    message.window = data->x_win;
    message.message_type = state_atom_;
    message.format = 32;
    message.data.l[0] = requested ? 1 : 0; // EWMH ADD / REMOVE, never TOGGLE.
    message.data.l[1] = attention_atom_;
    message.data.l[3] = 1; // Application, not a pager.
    if (XSendEvent(display, backend.root_window(), False,
                   SubstructureRedirectMask | SubstructureNotifyMask, &event)) {
        attention_requested_ = requested;
        XFlush(display);
    }
}

void TerminalTabs::sync_attention() {
    if (!tabs_.empty() && viewing(tabs_[active_tab_].get()) && unread_bells_.erase(tabs_[active_tab_].get())) {
        update(tab_bar_rect_);
        if (sessions_->is_visible()) refresh_sessions();
    }
    set_window_attention(!closing_window_ && !window_.is_focused() && !unread_bells_.empty());
}

void TerminalTabs::launch_error(const std::string &message) {
    std::fprintf(stderr, "szponterm: %s\n", message.c_str());
    if (closing_window_ || dialog_->is_visible()) return;
    if (auto *focus = window_.focused_widget()) previous_focus_ = focus->weak_from_this();
    else previous_focus_.reset();
    add_child(dialog_);
    dialog_->arrange({0, 0, width(), height()});
    dialog_->present("Could not start terminal", message, tabs_.empty() ? "Close" : "OK", {});
}

void TerminalTabs::add_tab(const std::vector<std::string> &command, const std::string &title) {
    if (closing_window_ || dialog_->is_visible() || pending_) return;
    auto tab = std::make_shared<TerminalWidget>();
    TerminalProfiles::instance().refresh();
    int top = tab_bar_visible(true) ? ui_px(36) : 0;
    tab->arrange({0, top, width(), std::max(0, height() - top)});
    std::string directory;
    if (command.empty() && !tabs_.empty()) directory = tabs_[active_tab_]->working_directory();
    pending_ = tab;
    tab->start_async(command, title, directory, [weak = weak_from_this()](bool ok) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || !self->pending_) return;
        auto tab = std::move(self->pending_);
        if (!ok) self->launch_error(tab->start_error());
        else self->attach_tab(std::move(tab));
    });
}

void TerminalTabs::attach_tab(Tab tab) {
    tab->bell.connect([this, view = tab.get()] {
        if (closing_window_ || view->closing() || view->parent() != this || viewing(view)) return;
        if (!unread_bells_.insert(view).second) return;
        update(tab_bar_rect_);
        if (sessions_->is_visible()) refresh_sessions();
        sync_attention();
    });
    tab->error.connect([](int code) { std::fprintf(stderr, "szponterm: terminal error %d\n", code); });
    tab->start_failed.connect([this](const std::string &message) { launch_error(message); });
    tab->title_changed.connect([this](const std::string &) { sync_window_title(); });
    tab->metrics_changed.connect([this] { update_hints(); });
    tab->process_exited.connect([this, view = tab.get()](int) {
        if (view->closing()) {
            remove_tab(view);
            return;
        }
        if (reviewed_tab_.lock().get() == view) dialog_->dismiss();
        sync_window_title();
    });
    tab->shortcut.connect([this](KeyEvent &event, bool application) { shortcut(event, application); });
    tab->add_menu_action("New Tab", [this] { add_tab(); });
    tab->add_menu_action("All Tabs  Ctrl+Shift+L", [this] { toggle_sessions(); });
    tab->add_menu_action("Preferences", [this] { open_preferences(); });
    add_child(tab);
    add_child(sessions_);
    add_child(dialog_); // Keep the modal panel above every terminal.
    tabs_.push_back(tab);
    switch_tab(static_cast<int>(tabs_.size()) - 1);
}

void TerminalTabs::close_window() {
    if (tabs_.empty()) {
        pending_.reset();
        Application::instance()->quit(1);
        return;
    }
    request_close(nullptr);
}

bool TerminalTabs::paste_paths(const std::vector<std::string> &paths) {
    if (closing_window_ || tabs_.empty() || dialog_->is_visible()) return false;
    auto tab = tabs_[active_tab_];
    return tab->paste_paths(paths);
}

void TerminalTabs::request_close(Tab target, const Review &approved) {
    if (closing_window_ || dialog_->is_visible()) return;
    hide_sessions();
    Review current;
    std::vector<Tab> sessions;
    bool confirm = false;
    for (auto &tab : tabs_) {
        if ((target && tab != target) || tab->closing()) continue;
        tab->cancel_paste();
        auto state = tab->activity();
        if (state.at_risk() && std::find(approved.begin(), approved.end(), state) == approved.end()) confirm = true;
        sessions.push_back(tab);
        current.push_back(std::move(state));
    }
    if (confirm) {
        reviewed_tab_ = target;
        if (auto *focus = window_.focused_widget()) previous_focus_ = focus->weak_from_this();
        else previous_focus_.reset();
        auto title = target ? "Close this tab?" : "Close all terminal tabs?";
        dialog_->present(title, "Commands may still be running.\nClosing can lose unsaved work.",
            target ? "Close Tab" : "Close All",
            [this, single = bool(target), weak = reviewed_tab_, review = std::move(current)] {
                auto tab = weak.lock();
                if (single && (!tab || tab->parent() != this)) return;
                request_close(tab, review);
            });
        return;
    }
    // Commit only after every live session has passed the same review.
    if (!target) {
        closing_window_ = true;
        set_window_attention(false);
        pending_.reset();
    }
    for (size_t i = 0; i < sessions.size(); ++i) {
        // A reaped child will never send another process_exited signal.
        if (sessions[i]->finished()) remove_tab(sessions[i].get());
        else sessions[i]->request_close(std::move(current[i]));
    }
}

void TerminalTabs::remove_tab(TerminalWidget *view) {
    auto it = std::find_if(tabs_.begin(), tabs_.end(), [view](const auto &t) { return t.get() == view; });
    if (it == tabs_.end()) return;
    int index = static_cast<int>(it - tabs_.begin());
    bool dismiss = reviewed_tab_.lock() == tabs_[index];
    unread_bells_.erase(view);
    remove_child(tabs_[index]);
    tabs_.erase(tabs_.begin() + index);
    if (index < first_tab_) --first_tab_;
    tab_hits_.clear();
    if (tabs_.empty()) {
        set_window_attention(false);
        pending_.reset();
        dialog_->dismiss();
        Application::instance()->quit(0);
        return;
    }
    switch_tab(active_tab_ - (index < active_tab_));
    if (dismiss) dialog_->dismiss();
}

void TerminalTabs::switch_tab(int index) {
    sessions_->set_visible(false);
    active_tab_ = std::clamp(index, 0, static_cast<int>(tabs_.size()) - 1);
    for (size_t i = 0; i < tabs_.size(); ++i) {
        bool active = static_cast<int>(i) == active_tab_;
        if (!active && tabs_[i]->is_visible()) tabs_[i]->cancel_paste();
        tabs_[i]->set_visible(active);
    }
    arrange(bounds());
    if (!dialog_->is_visible()) {
        if (closing_window_ || tabs_[active_tab_]->closing()) window_.set_focused_widget(nullptr);
        else tabs_[active_tab_]->restore_input_focus();
    }
    sync_attention();
    sync_window_title();
    update();
}

void TerminalTabs::shortcut(KeyEvent &event, bool application) {
    if (tabs_.empty() || dialog_->is_visible() || closing_window_) return;
    const auto sym = event.keysym();
    const auto mods = event.modifiers();
    if (mods.ctrl && mods.shift) {
        if (sym == XK_T || sym == XK_t) add_tab();
        else if (sym == XK_L || sym == XK_l) toggle_sessions();
        else if (sym == XK_W || sym == XK_w) request_close(tabs_[active_tab_]);
        else if (sym == XK_P || sym == XK_p) open_preferences();
        else if (sym == XK_Tab || sym == XK_ISO_Left_Tab)
            switch_tab((active_tab_ + tabs_.size() - 1) % tabs_.size());
        else return;
    } else if (mods.ctrl && sym == XK_Tab) {
        switch_tab((active_tab_ + 1) % tabs_.size());
    } else if (!application && mods.alt && sym >= XK_1 && sym <= XK_9) {
        if (sym - XK_1 < tabs_.size()) switch_tab(sym - XK_1);
    } else return;
    event.accept();
}

void TerminalTabs::toggle_sessions() {
    if (sessions_->is_visible()) return hide_sessions();
    if (tabs_.empty() || dialog_->is_visible() || closing_window_) return;
    refresh_sessions();
    sessions_->set_selected(active_tab_);
    sessions_->set_visible(true);
    sessions_->set_focus();
}

void TerminalTabs::refresh_sessions() {
    std::vector<ListEntry> entries;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        std::string label = std::to_string(i + 1) + ". " + tab_title(*tabs_[i]);
        if (unread_bells_.count(tabs_[i].get())) label.insert(0, "! ");
        entries.push_back({std::move(label), {}, {}});
    }
    sessions_->set_entries(std::move(entries), sessions_->is_visible());
}

void TerminalTabs::hide_sessions() {
    if (!sessions_->is_visible()) return;
    sessions_->set_visible(false);
    if (!tabs_.empty() && !tabs_[active_tab_]->closing()) tabs_[active_tab_]->restore_input_focus();
    else window_.set_focused_widget(nullptr);
}

void TerminalTabs::on_key_down(KeyEvent &event) {
    if (!sessions_->is_visible()) return;
    if (event.keysym() == XK_Escape) {
        hide_sessions();
        event.accept();
    } else shortcut(event, false);
}

void TerminalTabs::layout_tabs(bool reveal_active) {
    // A PTY can disappear between two pointer events. Never close its
    // replacement at the same coordinates before the new strip is drawn.
    tabs_painted_ = false;
    tab_hits_.clear();
    const int count = static_cast<int>(tabs_.size());
    const int row = ThemeManager::instance().control_height() + ui_px(4);
    const int top = tab_bar_rect_.bottom();
    const int rows = std::min({count, 12, std::max(1, (height() - top) / row)});
    const int menu_w = std::min(width(), ui_px(340));
    sessions_->arrange({width() - menu_w, top, menu_w, std::min(height() - top, rows * row)});
    if (!count || tab_bar_rect_.is_empty()) return;

    const int pad = ui_px(6);
    const int gap = ui_px(4);
    const int min_tab = ui_px(88);
    const int btn_h = ui_px(24);
    const int btn_y = (tab_bar_rect_.height - btn_h) / 2;

    // Reserve the session picker and a tab before fitting optional tools.
    int rx = width() - pad;
    auto place_right = [&](int w, int reserve) -> Rect {
        if (rx - w - gap < pad + reserve) return {};
        rx -= w;
        Rect r{rx, btn_y, w, btn_h};
        rx -= gap;
        return r;
    };
    sessions_btn_ = {std::max(0, rx - ui_px(38)), btn_y, std::min(width(), ui_px(38)), btn_h};
    rx = sessions_btn_.x - gap;
    // Keep room for either two tabs or a compact tab with both arrows.
    int reserve = min_tab;
    if (count == 2) reserve = std::min(rx - pad, 2 * min_tab + gap);
    if (count > 2) reserve = ui_px(64) + 2 * (btn_h + gap);
    new_tab_btn_ = place_right(ui_px(28), reserve);
    prefs_btn_ = place_right(ui_px(46), reserve);
    find_btn_ = place_right(ui_px(42), reserve);
    zoom_in_btn_ = place_right(ui_px(28), reserve + ui_px(28) + gap);
    zoom_out_btn_ = zoom_in_btn_.is_empty() ? Rect{} : place_right(ui_px(28), reserve);
    clear_btn_ = place_right(ui_px(44), reserve);
    prev_btn_ = next_btn_ = {};
    if (count > (rx - pad + gap) / (min_tab + gap) && rx - pad >= ui_px(64) + 2 * (btn_h + gap)) {
        next_btn_ = place_right(btn_h, ui_px(64) + btn_h + gap);
        prev_btn_ = place_right(btn_h, ui_px(64));
    }
    const int available = rx - pad;
    const int visible = std::clamp((available + gap) / (min_tab + gap), 1, count);
    if (reveal_active) first_tab_ = std::clamp(first_tab_, active_tab_ - visible + 1, active_tab_);
    first_tab_ = std::clamp(first_tab_, 0, count - visible);
    const int w = std::min(ui_px(184), (available - (visible - 1) * gap) / visible);
    if (w < ui_px(24)) return;
    for (int i = 0; i < visible; ++i) {
        Rect box{pad + i * (w + gap), gap, w, top - gap};
        Rect close;
        if (w >= ui_px(60)) {
            int size = ui_px(16);
            close = {box.right() - size - pad, box.y + (box.height - size) / 2, size, size};
        }
        tab_hits_.push_back({tabs_[first_tab_ + i], box, close});
    }
}

void TerminalTabs::scroll_tabs(int delta) {
    first_tab_ += delta;
    layout_tabs(false);
    update(tab_bar_rect_);
}

void TerminalTabs::on_paint(Painter &painter) {
    if (tabs_.empty() || !tab_bar_visible()) return;
    auto pal = tabs_[active_tab_]->current_palette();
    auto &theme = current_theme();
    painter.fill_rect(tab_bar_rect_, pal.chrome_bg);
    painter.fill_rect({0, tab_bar_rect_.bottom() - 1, width(), 1}, pal.chrome_border);

    auto draw_util = [&](const Rect &r, const std::string &label, bool highlight = false) {
        if (r.is_empty()) return;
        painter.fill_rounded_rect(r, ui_px(6), highlight ? pal.accent.with_opacity(0.2f) : theme.control_bg());
        painter.draw_rounded_rect(r, ui_px(6), highlight ? pal.accent : theme.control_border(), 1);
        painter.draw_text(r, label, theme.caption_font(), highlight ? pal.accent : theme.text_primary(),
                          TextAlignment::Center, VerticalAlignment::Center);
    };
    draw_util(prev_btn_, "<", first_tab_ > 0);
    draw_util(next_btn_, ">", first_tab_ + tab_hits_.size() < tabs_.size());
    draw_util(sessions_btn_, "Tabs", !unread_bells_.empty());
    draw_util(new_tab_btn_, "+");
    draw_util(find_btn_, "Find", tabs_[active_tab_]->search_open());
    draw_util(zoom_out_btn_, "A-");
    draw_util(zoom_in_btn_, "A+");
    draw_util(clear_btn_, "Clear");
    draw_util(prefs_btn_, "Prefs", prefs_win_ && prefs_win_->is_visible());

    for (const auto &[tab, box, close_box] : tab_hits_) {
        bool active = tab == tabs_[active_tab_];
        if (active) {
            painter.fill_rounded_rect({box.x, box.y, box.width, box.height + ui_px(4)}, ui_px(7), pal.bg);
            painter.fill_rect({box.x + ui_px(8), box.y + 1, std::max(4, box.width - ui_px(16)), ui_px(2)}, pal.accent);
        } else {
            painter.fill_rounded_rect({box.x, box.y + ui_px(2), box.width, box.height - ui_px(4)},
                                      ui_px(6), theme.control_bg().with_opacity(0.75f));
        }

        int end = close_box.is_empty() ? box.right() : close_box.x;
        Rect label{box.x + ui_px(8), box.y, end - box.x - ui_px(10), box.height};
        if (unread_bells_.count(tab.get())) {
            int size = ui_px(8);
            painter.fill_rounded_rect({label.x, box.y + (box.height - size) / 2, size, size}, size / 2, pal.accent);
            label.x += ui_px(12);
            label.width -= ui_px(12);
        }
        painter.push_clip(label);
        painter.draw_text(label, tab_title(*tab), theme.caption_font(), active ? pal.fg : theme.text_secondary(),
                          TextAlignment::Left, VerticalAlignment::Center);
        painter.pop_clip();
        if (!close_box.is_empty()) draw_symbol(painter, Symbol::Close, close_box.shrunk_by({ui_px(3)}), theme.text_muted());
    }
    tabs_painted_ = true;
}

void TerminalTabs::on_mouse_wheel(MouseEvent &event) {
    if (tabs_.empty() || dialog_->is_visible() || closing_window_ || !tab_bar_rect_.contains(event.pos())) return;
    scroll_tabs(event.wheel() < 0 ? -1 : 1);
    event.accept();
}

void TerminalTabs::on_mouse_down(MouseEvent &event) {
    if (tabs_.empty() || dialog_->is_visible() || closing_window_) return;
    auto tab = tabs_[active_tab_];
    if (tab_bar_visible() && tab_bar_rect_.contains(event.pos()) && event.button() == MouseButton::Left) {
        if (sessions_btn_.contains(event.pos())) return toggle_sessions();
        hide_sessions();
        if (prev_btn_.contains(event.pos())) return scroll_tabs(-1);
        if (next_btn_.contains(event.pos())) return scroll_tabs(1);
        if (!tabs_painted_) return;
        if (new_tab_btn_.contains(event.pos())) { add_tab(); return; }
        if (find_btn_.contains(event.pos())) { tab->toggle_search(); return; }
        if (zoom_out_btn_.contains(event.pos())) { tab->zoom(-1); return; }
        if (zoom_in_btn_.contains(event.pos())) { tab->zoom(1); return; }
        if (clear_btn_.contains(event.pos())) { tab->clear_active(); return; }
        if (prefs_btn_.contains(event.pos())) { open_preferences(); return; }
        for (const auto &hit : tab_hits_) {
            if (hit.close_box.contains(event.pos())) return request_close(hit.tab);
            if (hit.box.contains(event.pos())) {
                auto it = std::find(tabs_.begin(), tabs_.end(), hit.tab);
                if (it != tabs_.end()) switch_tab(static_cast<int>(it - tabs_.begin()));
                return;
            }
        }
        return;
    }
}

namespace {
// Only the worker accesses the result and merge state between start and join.
struct PreferenceSave {
    const TerminalProfile draft, base;
    TerminalMerge merge;
    TerminalProfile published;
    ProfileSave result{ProfileSave::Failed};
    std::string error;
    std::atomic<bool> done{false};

    PreferenceSave(const TerminalProfile &local, const TerminalProfile &saved) : draft(local), base(saved) {}

    void run() {
        result = ProfileSave::Failed;
        for (int attempt = 0; ; ++attempt) {
            if (!TerminalProfiles::prepare_disk(draft, base, merge, error)) break;
            // ProfileIO takes a nonblocking exclusive lock. Back off only on
            // contention, and revalidate all reviewed choices on each retry.
            errno = 0;
            result = TerminalProfiles::publish(draft, base, error, merge, {}, published);
            if (result != ProfileSave::Failed || (errno != EAGAIN && errno != EWOULDBLOCK) || attempt >= 40) break;
            usleep(50000);
        }
        done = true;
    }
};
} // namespace

void TerminalTabs::open_preferences() {
    if (closing_window_) return;
    class PrefsRoot final : public Widget {
    public:
        explicit PrefsRoot(std::function<void()> close) : Widget("TermPrefs"), close_(close) {
            reload();
            connection_ = TerminalProfiles::instance().changed.connect([this] {
                if (!timer_ && !dialog_->is_visible() && error_.empty() && controls_.draft() == saved_) reload();
            });
            reload_btn_->on_click.connect([this] { if (!timer_) reload(); });
            cancel_btn_->on_click.connect(close);
            save_btn_->set_style(ButtonStyle::Primary);
            save_btn_->on_click.connect([this] {
                if (timer_ || dialog_->is_visible()) return;
                job_ = std::make_unique<PreferenceSave>(controls_.draft(), saved_);
                save();
            });
            for (const auto &row : controls_.rows()) add_child(row.control);
            add_child(reload_btn_);
            add_child(cancel_btn_);
            add_child(save_btn_);
            add_child(dialog_);
        }

        ~PrefsRoot() override {
            TerminalProfiles::instance().changed.disconnect(connection_);
            // Closing the panel only hides it. At application teardown drain
            // the worker before releasing its snapshots or exiting libc.
            if (timer_) {
                if (auto app = Application::instance()) app->cancel_timer(timer_);
                pthread_join(worker_, nullptr);
            }
        }

        bool resume_on_open() const { return timer_ || unseen_result_; }
        void opened() {
            unseen_result_ = false;
            if (!timer_ && job_ && job_->merge.conflicted() && !dialog_->is_visible()) resolve();
        }

    private:
        void set_busy(bool busy) {
            for (const auto &row : controls_.rows()) row.control->set_enabled(!busy);
            reload_btn_->set_enabled(!busy);
            save_btn_->set_enabled(!busy);
            cancel_btn_->set_text(busy ? "Hide" : "Cancel");
            if (busy) cancel_btn_->set_focus();
            update();
        }

        void save() {
            if (timer_) return;
            job_->done = false;
            if (pthread_create(&worker_, nullptr, [](void *data) -> void * {
                    static_cast<PreferenceSave *>(data)->run();
                    return nullptr;
                }, job_.get())) {
                error_ = "Could not start save worker. Retry saving.";
                job_.reset();
                update();
                return;
            }
            error_.clear();
            timer_ = Application::instance()->set_interval(25, [weak = weak_from_this()] {
                auto self = std::dynamic_pointer_cast<PrefsRoot>(weak.lock());
                if (self && self->timer_ && self->job_->done) self->finish();
            });
            set_busy(true);
        }

        void resolve() {
            job_->merge.resolve(*dialog_, [this] { save(); });
        }

        void finish() {
            Application::instance()->cancel_timer(timer_);
            pthread_join(worker_, nullptr);
            auto result = job_->result;
            if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced) {
                // A newer Settings publication may already have reached the
                // watcher. Refresh from the current path rather than regress it.
                TerminalProfiles::instance().refresh();
                saved_ = job_->published;
                controls_.load(saved_);
            }
            timer_ = 0;
            set_busy(false);
            unseen_result_ = !window()->is_visible() && result != ProfileSave::Saved;
            if (job_->merge.conflicted()) {
                if (!unseen_result_) resolve();
                return;
            }
            error_ = std::move(job_->error);
            job_.reset();
            if (result == ProfileSave::Saved) close_();
        }

        void reload() {
            saved_ = TerminalProfiles::instance().read();
            controls_.load(saved_);
            error_.clear();
            update();
        }

        void arrange(Rect b) override {
            Widget::arrange(b);
            int pad = ui_px(18);
            int y = ui_px(56);
            int row_h = ui_px(42);
            int ctrl_w = std::clamp(width() * 52 / 100, ui_px(160), ui_px(280));
            int ch = ThemeManager::instance().control_height();
            for (const auto &row : controls_.rows()) {
                int cw = dynamic_cast<Switch *>(row.control.get()) ? ui_px(56) : ctrl_w;
                row.control->arrange({width() - pad - cw, y + (row_h - ch) / 2, cw, ch});
                y += row_h;
            }
            int bw = ui_px(88);
            int by = height() - pad - ch;
            reload_btn_->arrange({pad, by, bw, ch});
            save_btn_->arrange({width() - pad - bw, by, bw, ch});
            cancel_btn_->arrange({save_btn_->pos().x - ui_px(8) - bw, by, bw, ch});
            dialog_->arrange({0, 0, width(), height()});
        }

    protected:
        void on_paint(Painter &painter) override {
            auto &theme = current_theme();
            painter.fill_rect({0, 0, width(), height()}, theme.background());
            int pad = ui_px(18);
            painter.draw_text({pad, ui_px(14), width() - 2 * pad, ui_px(26)},
                              "SzponTerm Preferences", theme.title_font(), theme.text_primary());
            painter.fill_rect({pad, ui_px(46), width() - 2 * pad, 1}, theme.surface_border());

            for (const auto &row : controls_.rows()) {
                painter.draw_text({pad, row.control->pos().y, width() / 2, row.control->height()},
                                  row.label, theme.default_font(), theme.text_primary(),
                                  TextAlignment::Left, VerticalAlignment::Center);
            }
            painter.draw_text({pad, save_btn_->pos().y - ui_px(28), width() - 2 * pad, ui_px(24)},
                              timer_ ? "Saving preferences…" : error_, theme.caption_font(),
                              timer_ ? theme.text_primary() : theme.danger());
        }

    private:
        TerminalControls controls_;
        TerminalProfile saved_;
        std::unique_ptr<PreferenceSave> job_;
        pthread_t worker_{};
        TimerId timer_{};
        bool unseen_result_{};
        ConnectionId connection_{};
        std::function<void()> close_;
        std::shared_ptr<DialogPanel> dialog_{std::make_shared<DialogPanel>()};
        std::string error_;
        std::shared_ptr<Button> reload_btn_{std::make_shared<Button>("Reload")};
        std::shared_ptr<Button> cancel_btn_{std::make_shared<Button>("Cancel")};
        std::shared_ptr<Button> save_btn_{std::make_shared<Button>("Save")};
    };

    if (prefs_win_) {
        auto *root = static_cast<PrefsRoot *>(prefs_win_->root_widget());
        if (prefs_win_->is_visible() || root->resume_on_open()) {
            bool reopening = !prefs_win_->is_visible();
            prefs_win_->show();
            if (reopening) root->opened();
            return;
        }
    }
    prefs_win_ = std::make_shared<Window>(Size{ui_px(540), ui_px(520)}, "SzponTerm Preferences");
    prefs_win_->set_app_id("szponterm");
    auto hide = [this] {
        prefs_win_->hide();
        update();
    };
    prefs_win_->set_close_guard([hide] { hide(); return false; });
    prefs_win_->set_root_widget(std::make_shared<PrefsRoot>(hide));
    prefs_win_->show();
}

} // namespace SzponTerm
