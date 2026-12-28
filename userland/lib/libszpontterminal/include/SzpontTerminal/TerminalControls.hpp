#pragma once

#include <SzpontTerminal/TerminalProfile.hpp>
#include <SzpontUI/Widgets/Controls.hpp>
#include <SzpontUI/Widgets/TextBox.hpp>
#include <X11/keysym.h>
#include <algorithm>
#include <cstdlib>

namespace SzpontTerminal {

using SzpontUI::Widget;
using SzpontUI::Signal;
using SzpontUI::TextBox;
using SzpontUI::Switch;
using SzpontUI::SegmentedControl;

// Both editors use the same draft and choices, but lay out their own rows.
class TerminalControls {
public:
    struct Row {
        const char *label;
        std::shared_ptr<Widget> control;
    };

    TerminalControls() {
        number("Font size (px)", &TerminalProfile::font_size);
        choice("Color palette", &TerminalProfile::palette, {"theme", "emerald", "cyber", "contrast"});
        choice("Cursor style", &TerminalProfile::cursor_style, {"block", "underline", "beam"});
        toggle("Blinking cursor", &TerminalProfile::cursor_blink);
        number("Scrollback lines", &TerminalProfile::scrollback);
        choice("Tab bar", &TerminalProfile::tab_mode, {"always", "multiple", "never"});
        toggle("Status bar", &TerminalProfile::status_bar);
        choice("Inner padding", &TerminalProfile::padding, {"compact", "normal", "relaxed"});
        shell_->on_click.connect([this] {
            auto *win = shell_->window();
            if (!win || !win->root_widget()) return;
            if (!picker_->parent()) win->root_widget()->add_child(picker_);
            picker_->present(draft_.shell, translate_);
        });
        picker_->done.connect([this](bool accept) {
            shell_->set_focus();
            bool edited = accept && draft_.shell != picker_->path();
            if (edited) draft_.shell = picker_->path();
            refresh_shell();
            if (edited) changed();
        });
        rows_.push_back({"Shell (new tabs)", shell_});
        reload_.connect([this] {
            if (picker_->is_visible()) picker_->dismiss(false);
            refresh_shell();
        });
    }

    void set_translator(TerminalTranslate translate) {
        translate_ = std::move(translate);
        translate_choices_();
        if (picker_->is_visible()) picker_->translate(translate_);
        refresh_shell();
    }

    const std::vector<Row> &rows() const { return rows_; }
    const TerminalProfile &draft() const { return draft_; }
    void load(const TerminalProfile &profile) {
        draft_ = profile;
        reload_();
    }
    Signal<> changed;

private:
    // A root-level panel keeps the list scrollable even in the fixed-height
    // preferences window. Only confirming the panel alters the editor draft.
    class ShellPicker final : public Widget {
    public:
        ShellPicker() : Widget("ShellPicker") {
            set_visible(false);
            add_child(list_);
            add_child(path_);
            add_child(cancel_);
            add_child(select_);
            select_->set_accent(true);
            list_->on_selected.connect([this](int i) {
                if (i == static_cast<int>(paths_.size())) {
                    path_->set_text(custom_);
                    path_->set_focus();
                } else path_->set_text(paths_.at(i));
                validate();
            });
            list_->on_activated.connect([this](int i) {
                if (i == static_cast<int>(paths_.size())) path_->set_focus();
                else dismiss(true);
            });
            path_->on_text_changed.connect([this](const std::string &text) {
                custom_ = text;
                list_->set_selected(paths_.size());
                validate();
            });
            path_->on_return_pressed.connect([this](const std::string &) { dismiss(true); });
            cancel_->on_click.connect([this] { dismiss(false); });
            select_->on_click.connect([this] { dismiss(true); });
        }

        const std::string &path() const { return path_->text(); }
        Signal<bool> done;

        void translate(const TerminalTranslate &tr) {
            std::vector<SzpontUI::ListEntry> entries;
            for (const auto &p : paths_) entries.push_back({p.substr(p.rfind('/') + 1), p, {}});
            entries.push_back({tr("Custom program"), tr("Absolute path"), {}});
            title_ = tr("Shell (new tabs)");
            warning_ = tr("Unavailable. Choose an executable program.");
            cancel_->set_text(tr("Cancel"));
            select_->set_text(tr("Use shell"));
            path_->set_placeholder(tr("Absolute path"));
            list_->set_entries(std::move(entries), is_visible());
            update();
        }

        void present(const std::string &current, const TerminalTranslate &tr) {
            paths_ = installed_shells();
            auto index = std::find(paths_.begin(), paths_.end(), current) - paths_.begin();
            custom_ = index == static_cast<int>(paths_.size()) ? current : "";
            translate(tr);
            path_->set_text(current);
            set_visible(true);
            fit();
            list_->set_selected(index);
            validate();
            window()->set_focus_scope(this);
            list_->set_focus();
        }

        void dismiss(bool accept) {
            if (accept && !validate()) return;
            window()->set_focus_scope(nullptr);
            update();
            set_visible(false);
            done(accept);
        }

        void fit() {
            using SzpontUI::ui_px;
            auto *root = window()->root_widget();
            Widget::arrange({0, 0, root->width(), root->height()});
            int w = std::min(width() - ui_px(20), ui_px(460));
            int h = std::min(height() - ui_px(20), ui_px(360));
            card_ = {(width() - w) / 2, (height() - h) / 2, w, h};
            int pad = ui_px(16), gap = ui_px(8), x = card_.x + pad;
            int ch = SzpontUI::ThemeManager::instance().control_height();
            int y = card_.bottom() - pad - ch, inner = w - 2 * pad;
            int half = (inner - gap) / 2;
            cancel_->arrange({x, y, half, ch});
            select_->arrange({x + half + gap, y, half, ch});
            y -= ch + gap;
            path_->arrange({x, y, inner, ch});
            int top = card_.y + ui_px(48);
            list_->arrange({x, top, inner, std::max(1, y - gap - top)});
        }

    private:
        bool validate() {
            bool valid = shell_available(path());
            select_->set_enabled(valid);
            update();
            return valid;
        }
        void on_key_down(SzpontUI::KeyEvent &event) override {
            if (event.keysym() == XK_Escape) dismiss(false);
            event.accept();
        }
        void on_paint(SzpontUI::Painter &p) override {
            using namespace SzpontUI;
            auto &theme = current_theme();
            p.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
            p.fill_rounded_rect(card_, theme.corner_radius_card(), theme.surface());
            bool valid = select_->is_enabled();
            p.draw_text({card_.x + ui_px(16), card_.y + ui_px(12), card_.width - ui_px(32), ui_px(30)},
                        valid ? title_ : warning_, theme.default_font(), valid ? theme.text_primary() : theme.danger());
        }
        SzpontUI::Rect card_{};
        std::vector<std::string> paths_;
        std::string custom_, title_, warning_;
        std::shared_ptr<SzpontUI::ListBox> list_{std::make_shared<SzpontUI::ListBox>()};
        std::shared_ptr<TextBox> path_{std::make_shared<TextBox>()};
        std::shared_ptr<SzpontUI::Button> cancel_{std::make_shared<SzpontUI::Button>()};
        std::shared_ptr<SzpontUI::Button> select_{std::make_shared<SzpontUI::Button>()};
    };

    class ShellButton final : public SzpontUI::Button {
    public:
        explicit ShellButton(ShellPicker &picker) : picker_(picker) {}
        void arrange(SzpontUI::Rect bounds) override {
            Button::arrange(bounds);
            if (picker_.is_visible()) picker_.fit();
        }
    private:
        ShellPicker &picker_;
    };

    void refresh_shell() {
        bool valid = shell_available(draft_.shell);
        shell_->set_style(valid ? SzpontUI::ButtonStyle::Default : SzpontUI::ButtonStyle::Danger);
        shell_->set_text(valid ? draft_.shell.substr(draft_.shell.rfind('/') + 1) + "  " + draft_.shell
                               : translate_("Unavailable") + " → /bin/sh");
    }

    void number(const char *label, int TerminalProfile::*field) {
        auto box = std::make_shared<TextBox>();
        box->on_text_changed.connect([this, field](const std::string &text) {
            draft_.*field = text.size() <= 6 && text.find_first_not_of("0123456789") == std::string::npos
                                ? std::atoi(text.c_str()) : 0;
            changed();
        });
        rows_.push_back({label, box});
        reload_.connect([this, box, field] { box->set_text(std::to_string(draft_.*field)); });
    }

    void toggle(const char *label, bool TerminalProfile::*field) {
        auto sw = std::make_shared<Switch>();
        sw->on_toggled.connect([this, field](bool value) {
            draft_.*field = value;
            changed();
        });
        rows_.push_back({label, sw});
        reload_.connect([this, sw, field] { sw->set_checked(draft_.*field); });
    }

    void choice(const char *label, std::string TerminalProfile::*field, std::vector<std::string> values) {
        auto seg = std::make_shared<SegmentedControl>();
        // Localized labels are presentation only; profiles store stable tokens.
        seg->set_options(values);
        translate_choices_.connect([this, seg, values] {
            auto labels = values;
            for (auto &label : labels) label = translate_(label.c_str());
            seg->set_options(std::move(labels));
        });
        seg->on_selected.connect([this, field, values](int index) {
            draft_.*field = values[index];
            changed();
        });
        rows_.push_back({label, seg});
        reload_.connect([this, seg, field, values] {
            seg->set_selected(std::find(values.begin(), values.end(), draft_.*field) - values.begin());
        });
    }

    TerminalProfile draft_;
    TerminalTranslate translate_{[](const char *s) { return std::string(s); }};
    std::shared_ptr<ShellPicker> picker_{std::make_shared<ShellPicker>()};
    std::shared_ptr<ShellButton> shell_{std::make_shared<ShellButton>(*picker_)};
    std::vector<Row> rows_;
    Signal<> reload_;
    Signal<> translate_choices_;
};

} // namespace SzpontTerminal
