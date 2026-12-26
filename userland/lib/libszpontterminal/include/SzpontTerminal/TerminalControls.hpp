#pragma once

#include <SzpontTerminal/TerminalProfile.hpp>
#include <SzpontUI/Widgets/Controls.hpp>
#include <SzpontUI/Widgets/TextBox.hpp>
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
        auto shell = std::make_shared<TextBox>();
        shell->on_text_changed.connect([this](const std::string &text) {
            draft_.shell = text;
            changed();
        });
        rows_.push_back({"Shell (new tabs)", shell});
        reload_.connect([this, shell] { shell->set_text(draft_.shell); });
    }

    const std::vector<Row> &rows() const { return rows_; }
    const TerminalProfile &draft() const { return draft_; }
    void load(const TerminalProfile &profile) {
        draft_ = profile;
        reload_();
    }
    Signal<> changed;

private:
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
        seg->set_options(std::move(values));
        seg->on_selected.connect([this, field, control = seg.get()](int index) {
            draft_.*field = control->options()[index];
            changed();
        });
        rows_.push_back({label, seg});
        reload_.connect([this, seg, field] {
            const auto &items = seg->options();
            seg->set_selected(std::find(items.begin(), items.end(), draft_.*field) - items.begin());
        });
    }

    TerminalProfile draft_;
    std::vector<Row> rows_;
    Signal<> reload_;
};

} // namespace SzpontTerminal
