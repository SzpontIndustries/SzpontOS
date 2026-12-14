#pragma once

#include <X11/Xlib.h>
#include <X11/extensions/shape.h>
#include <algorithm>
#include <cmath>

namespace SzpontDesktop {

inline void apply_rounded_shape(Display *display, Window window, int width, int height, int radius,
                                bool round_top = true, bool round_bottom = true) {
    if (!display || window == None) return;
    if (width <= 0 || height <= 0 || radius <= 0 || (!round_top && !round_bottom)) {
        XShapeCombineMask(display, window, ShapeBounding, 0, 0, None, ShapeSet);
        return;
    }

    int r = std::min({radius, width / 2, height / 2});
    if (r <= 0) {
        XShapeCombineMask(display, window, ShapeBounding, 0, 0, None, ShapeSet);
        return;
    }

    Pixmap mask = XCreatePixmap(display, window, static_cast<unsigned int>(width),
                                static_cast<unsigned int>(height), 1);
    if (mask == None) return;
    GC gc = XCreateGC(display, mask, 0, nullptr);
    if (!gc) {
        XFreePixmap(display, mask);
        return;
    }

    XSetForeground(display, gc, 0);
    XFillRectangle(display, mask, gc, 0, 0, static_cast<unsigned int>(width), static_cast<unsigned int>(height));
    XSetForeground(display, gc, 1);

    int top_h = round_top ? r : 0;
    int bot_h = round_bottom ? r : 0;
    int mid_h = height - top_h - bot_h;
    if (mid_h > 0) {
        XFillRectangle(display, mask, gc, 0, top_h, static_cast<unsigned int>(width),
                       static_cast<unsigned int>(mid_h));
    }

    const float r_eff = static_cast<float>(r) + 0.35f;
    const float r_eff_sq = r_eff * r_eff;
    const float r_f = static_cast<float>(r);

    for (int cy = 0; cy < r; ++cy) {
        float fy = r_f - (static_cast<float>(cy) + 0.5f);
        float max_fx_sq = r_eff_sq - fy * fy;
        int inset = r;
        if (max_fx_sq > 0.0f) {
            inset = std::max(0, static_cast<int>(std::ceil(r_f - 0.5f - std::sqrt(max_fx_sq))));
        }
        int span = width - 2 * inset;
        if (span <= 0) continue;
        if (round_top) {
            XFillRectangle(display, mask, gc, inset, cy, static_cast<unsigned int>(span), 1);
        }
        if (round_bottom) {
            XFillRectangle(display, mask, gc, inset, height - 1 - cy, static_cast<unsigned int>(span), 1);
        }
    }

    XShapeCombineMask(display, window, ShapeBounding, 0, 0, mask, ShapeSet);
    XFreeGC(display, gc);
    XFreePixmap(display, mask);
}

} // namespace SzpontDesktop
