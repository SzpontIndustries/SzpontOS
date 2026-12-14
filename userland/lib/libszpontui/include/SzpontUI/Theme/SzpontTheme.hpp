#pragma once

#include <SzpontUI/Theme/Theme.hpp>

namespace SzpontUI {

class SzpontTheme : public Theme {
public:
    Color background() const override { return Color::from_hex("#0A1114"); }
    Color surface() const override { return Color::from_hex("#111C21"); }
    Color surface_hover() const override { return Color::from_hex("#18282F"); }
    Color surface_active() const override { return Color::from_hex("#1D373D"); }
    Color surface_border() const override { return Color::from_hex("#28424A"); }

    Color accent() const override { return Color::from_hex("#2DD4BF"); }
    Color accent_hover() const override { return Color::from_hex("#5EEAD4"); }
    Color accent_active() const override { return Color::from_hex("#14B8A6"); }
    Color accent_text() const override { return Color::from_hex("#05201D"); }

    Color text_primary() const override { return Color::from_hex("#ECF7F5"); }
    Color text_secondary() const override { return Color::from_hex("#A8C4BF"); }
    Color text_muted() const override { return Color::from_hex("#6E8E89"); }

    Color control_bg() const override { return Color::from_hex("#16242A"); }
    Color control_border() const override { return Color::from_hex("#3B5F68"); }
    Color control_hover() const override { return Color::from_hex("#1E323A"); }

    Color success() const override { return Color::from_hex("#34D399"); }
    Color warning() const override { return Color::from_hex("#FBBF24"); }
    Color danger() const override { return Color::from_hex("#FB7185"); }

    int corner_radius_card() const override { return 16; }
    int corner_radius_button() const override { return 9; }
    int corner_radius_input() const override { return 9; }

    Font default_font() const override {
        return Font("Inter", 14, FontWeight::Regular);
    }

    Font title_font() const override {
        return Font("Inter", 19, FontWeight::Bold);
    }

    Font caption_font() const override {
        return Font("Inter", 12, FontWeight::Regular);
    }

    Font mono_font() const override {
        return Font("DejaVu Sans Mono", 13, FontWeight::Regular);
    }
};

} // namespace SzpontUI
