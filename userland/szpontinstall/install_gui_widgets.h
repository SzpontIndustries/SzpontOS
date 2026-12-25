#pragma once

#include <SzpontUI/SzpontUI.hpp>
#include <X11/keysym.h>
#include "install_gui_controller.h"

namespace Installer {
using namespace SzpontUI;

inline void label(Painter &p, Rect r, std::string_view text, Font font, Color color,
                  TextAlignment align = TextAlignment::Left) {
    p.push_clip(r);
    p.draw_text(r, text, font, color, align);
    p.pop_clip();
}

inline void marker(Painter &p, Rect r, int number, bool active, bool done) {
    auto &t = current_theme();
    int radius = r.height / 2;
    p.fill_rounded_rect(r, radius, done ? t.success() : active ? t.accent() : t.control_bg());
    if (done) draw_symbol(p, Symbol::Check, r.shrunk_by(Insets(ui_px(4))), t.accent_text());
    else label(p, r, std::to_string(number), t.caption_font().with_weight(FontWeight::Bold),
               active ? t.accent_text() : t.text_secondary(), TextAlignment::Center);
}

inline std::string capacity(uint64_t sectors) {
    char size[32];
    return install_capacity(sectors, size);
}

// A single target gets a full drive card. Multiple targets use the native
// scrollable list with the same keyboard selection and focus order.
class DriveList final : public ListBox {
public:
    void load(std::vector<ListEntry> entries, const device_t *first) {
        single = entries.size() == 1 ? first : nullptr;
        set_entries(std::move(entries));
    }

private:
    const device_t *single = nullptr;

    void on_paint(Painter &p) override {
        if (!single || height() < ui_px(84)) return ListBox::on_paint(p);
        auto &t = current_theme();
        bool chosen = selected() == 0;
        Rect frame{0, 0, width(), height()};
        p.fill_rounded_rect(frame, ui_px(10), chosen ? t.surface_active() : t.control_bg());
        p.draw_rounded_rect(frame, ui_px(10), is_focused() || chosen ? t.accent() : t.control_border(), is_focused() ? 2 : 1);
        int cy = height() / 2, x = ui_px(65), w = width() - x - ui_px(12);
        Color ink = chosen ? t.accent() : t.text_secondary();
        Rect drive{ui_px(17), cy - ui_px(15), ui_px(32), ui_px(30)};
        p.draw_rounded_rect(drive, ui_px(6), ink, 2);
        p.fill_rect({drive.x, cy + ui_px(2), drive.width, 2}, ink);
        p.fill_rounded_rect({drive.x + ui_px(6), cy + ui_px(7), ui_px(5), ui_px(3)}, 1, ink);
        label(p, {x, cy - ui_px(36), w, ui_px(26)}, std::string("/dev/") + single->name,
              t.title_font(), t.text_primary());
        label(p, {x, cy - ui_px(8), w, ui_px(20)}, single->model[0] ? single->model : "Unknown model",
              t.default_font(), t.text_secondary());
        bool free = std::string_view(single->mounted) == "0";
        bool writable = std::string_view(single->mode) == "rw";
        const char *state = !free ? "In use or unknown" : writable ? "Writable" : "Not writable";
        label(p, {x, cy + ui_px(17), w, ui_px(20)}, capacity(single->size) + "   /   " +
              std::to_string(single->sector) + " B sectors   /   " + state,
              t.caption_font(), free && writable ? ink : t.warning());
    }

    void on_mouse_down(MouseEvent &e) override {
        if (single && e.button() == MouseButton::Left) set_selected(0, true);
        else ListBox::on_mouse_down(e);
    }

    void on_key_down(KeyEvent &e) override {
        if (e.keysym() != XK_Return && e.keysym() != XK_KP_Enter) ListBox::on_key_down(e);
    }
};

class PartitionList final : public ListBox {
public:
    void load(std::vector<ListEntry> rows, bool selected) {
        empty = rows.empty();
        has_disk = selected;
        set_entries(std::move(rows));
        set_selected(-1);
    }

private:
    bool empty = true, has_disk = false;
    void on_paint(Painter &p) override {
        ListBox::on_paint(p);
        if (!empty) return;
        auto &t = current_theme();
        int y = height() / 2;
        if (height() >= ui_px(108)) {
            int x = width() / 2 - ui_px(28);
            p.draw_rounded_rect({x, y - ui_px(40), ui_px(56), ui_px(22)}, ui_px(5), t.text_muted(), 2);
            p.fill_rect({x + ui_px(14), y - ui_px(40), 2, ui_px(22)}, t.text_muted());
            y += ui_px(16);
        }
        label(p, {0, y - ui_px(22), width(), ui_px(24)}, has_disk ? "No partitions detected" : "No disk selected",
              t.default_font().with_weight(FontWeight::Bold), t.text_primary(), TextAlignment::Center);
        label(p, {0, y + ui_px(3), width(), ui_px(20)}, has_disk ? "Installation creates a new GPT layout." :
              "Select a target to see its partitions.", t.caption_font(), t.text_secondary(), TextAlignment::Center);
    }
};

class Profiles final : public Widget {
public:
    Profiles() : Widget("Installation profiles") { set_focusable(true); }
    Signal<> changed;
    install_profile_t selected() const { return profile; }

    void configure(bool desktop, bool initial) {
        available = desktop;
        if (initial || !available) profile = available ? PROFILE_DESKTOP : PROFILE_CLI;
        update();
    }

private:
    bool available = false;
    install_profile_t profile = PROFILE_CLI;

    Rect tile(int i) const {
        int gap = ui_px(14), w = (width() - gap) / 2;
        return {i * (w + gap), 0, w, height()};
    }

    void select(install_profile_t next) {
        if (next == profile || (next == PROFILE_DESKTOP && !available)) return;
        profile = next;
        changed();
        update();
    }

    void on_mouse_down(MouseEvent &e) override {
        if (e.button() != MouseButton::Left) return;
        if (tile(0).contains(e.pos())) select(PROFILE_CLI);
        if (tile(1).contains(e.pos())) select(PROFILE_DESKTOP);
    }

    void on_key_down(KeyEvent &e) override {
        switch (e.keysym()) {
        case XK_Home: case XK_Left: case XK_Up: select(PROFILE_CLI); break;
        case XK_End: case XK_Right: case XK_Down: select(PROFILE_DESKTOP); break;
        case XK_space: select(profile == PROFILE_CLI ? PROFILE_DESKTOP : PROFILE_CLI); break;
        default: return;
        }
        e.accept();
    }

    void on_paint(Painter &p) override {
        auto &t = current_theme();
        for (int i = 0; i < 2; ++i) {
            Rect r = tile(i);
            bool selected = i == (profile == PROFILE_DESKTOP);
            Color ink = i && !available ? t.text_muted() : t.text_primary();
            int cy = r.height / 2, x = r.x + ui_px(54), w = r.width - ui_px(92);
            p.fill_rounded_rect(r, ui_px(12), selected ? t.surface_active() : t.control_bg());
            p.draw_rounded_rect(r, ui_px(12), selected ? t.accent() : t.control_border(),
                                selected && is_focused() ? ui_px(3) : 1);
            draw_symbol(p, i ? Symbol::Display : Symbol::Terminal,
                        {r.x + ui_px(16), cy - ui_px(13), ui_px(26), ui_px(26)},
                        selected ? t.accent() : t.text_secondary());
            label(p, {x, cy - ui_px(21), w, ui_px(23)}, i ? "Desktop" : "Command line",
                  t.title_font().with_size(ui_px(16)), ink);
            label(p, {x, cy + ui_px(2), w, ui_px(19)}, !i ? "Shell and system utilities" :
                  available ? "SzpontDesktop and graphical apps" : "Requires the full ISO",
                  t.caption_font(), t.text_secondary());
            Rect radio{r.right() - ui_px(34), cy - ui_px(9), ui_px(18), ui_px(18)};
            p.draw_rounded_rect(radio, ui_px(9), selected ? t.accent() : t.control_border(), ui_px(2));
            if (selected) p.fill_rounded_rect(radio.shrunk_by(Insets(ui_px(4))), ui_px(5), t.accent());
        }
    }
};

// The confirmation belongs to this review only. A delayed clipboard callback
// from another selection must never fill in the next disk's path.
class DiskConfirmation final : public TextBox {
    void on_key_down(KeyEvent &e) override {
        if (e.modifiers().ctrl && (e.keysym() == XK_v || e.keysym() == XK_V)) return;
        TextBox::on_key_down(e);
    }
};

inline void partition_map(Painter &p, Rect r, const layout_t &plan) {
    if (!plan.sector || !plan.total) return;
    auto &t = current_theme();
    uint64_t lengths[] = {plan.root_start - plan.esp_start, plan.root_end - plan.root_start,
                          (plan.home_end ? plan.home_end : plan.usable_end) - plan.root_end};
    const char *names[] = {"EFI boot  /  FAT32", plan.home_end ? "Root  /  Ext2" : "System & home  /  Ext2",
                           plan.home_end ? "/home  /  Ext2" : "Unallocated"};
    Color colors[] = {t.warning(), t.accent(), plan.home_end ? t.text_secondary() : t.control_border()};
    int x = r.x, gap = ui_px(3);
    int free_width = r.width - gap * 2;
    for (int i = 0; i < 3; ++i) {
        int w = i == 2 ? r.right() - x : static_cast<int>(double(lengths[i]) / plan.total * free_width);
        if (w > 0) p.fill_rounded_rect({x, r.y, w, ui_px(15)}, std::min(w / 2, ui_px(4)), colors[i]);
        x += w + gap;
        int col = r.x + i * r.width / 3;
        p.fill_rounded_rect({col, r.y + ui_px(35), ui_px(10), ui_px(10)}, ui_px(3), colors[i]);
        label(p, {col + ui_px(18), r.y + ui_px(29), r.width / 3 - ui_px(18), ui_px(22)},
              names[i], t.default_font(), t.text_secondary());
        label(p, {col + ui_px(18), r.y + ui_px(52), r.width / 3 - ui_px(18), ui_px(22)},
              lengths[i] ? capacity(lengths[i] * (plan.sector / 512)) : "0 B",
              t.title_font().with_size(ui_px(16)), t.text_primary());
    }
}

} // namespace Installer
